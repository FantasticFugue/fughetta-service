#pragma once

struct Shape {
    virtual ~Shape() = default;
    virtual double area() const = 0;
    virtual double perimeter() const = 0;
};

struct Circle : Shape {
    double radius;
    explicit Circle(double r) : radius(r) {}
    double area() const override;
    double perimeter() const override;
};

struct Square : Shape {
    double side;
    explicit Square(double s) : side(s) {}
    double area() const override;
    double perimeter() const override;
};

struct Tile final : Square {
    double grout;
    Tile(double s, double g) : Square(s), grout(g) {}
    double area() const override;
};

template <class Base> struct Scaled : Base {
    double factor;
    template <class... Args> explicit Scaled(double f, Args... args) : Base(args...), factor(f) {}
    double area() const override { return Base::area() * factor * factor; }
};
